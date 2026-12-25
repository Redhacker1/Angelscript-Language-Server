
namespace irrlicht::Nodes
{
    using namespace IrrAPI::Rendering;
    using namespace IrrAPI::SceneSystem; 

    shared class LightSceneNode : SceneNode, ISerializable
    {
        LightSceneNode(IrrAPI::Rendering::Light light)
        {
            this.light = light;
        }


        LightSceneNode(vector3df position, SColorf color, float radius)
        {
            this.light = IrrAPI::Rendering::Light();
            light.DiffuseColor = color.toSColor();
            light.SpecularColor = color.getInterpolated(SColor(255, 255, 255, 255), 0.7f).toSColor();
            SetRadius(radius);
            doLightRecalc();
        }

        LightSceneNode(NativeNodeInformation &in nodeInfo, FlaceDeserializer@ deserializer)
        {
            setPosition(nodeInfo.Position);
            setRotation(nodeInfo.Rotation);
            setScale(nodeInfo.Scale);
            setAutomaticCulling(ENodeCullingMode(nodeInfo.cullingMode));


            if(deserializer !is null)
            {
                BoundingBox = deserializer.ReadBox();
                light.Type = ELightType(deserializer.ReadS32());
                light.DiffuseColor = deserializer.ReadColorF().toSColor();
                light.SpecularColor = deserializer.ReadColorF().toSColor();
                light.CastShadows = deserializer.ReadBool();
                light.Direction = deserializer.Read3DVectF();
                light.Radius = deserializer.ReadF32();
                light.Attenuation = vector3df(0.f, 1.0f / light.Radius, 0.f);
            }
            else
            {
                light.DiffuseColor = SColor(255, 255, 255, 255);
                light.Position = nodeInfo.Position;
                light.Type = ELightType::Point;
                
            }

            //doLightRecalc();
        }

        void doLightRecalc()
        {
            if (light.Type == ELightType::Spot || light.Type == ELightType::Directional)
            {
                light.Direction = vector3df(.0f,.0f,1.0f);
                this.getAbsoluteTransformation().rotateVect(light.Direction);
                light.Direction = light.Direction.normalize();
            }
            if(light.Type == ELightType::Spot || light.Type == ELightType::Point)
            {
                const float r = light.Radius * light.Radius * 0.5f;
                BoundingBox.MaxEdge = vector3df( r, r, r );
                BoundingBox.MinEdge = vector3df( -r, -r, -r );
                setAutomaticCulling(ENodeCullingMode::Box);
                light.Position = getAbsolutePosition();
            }
            if(light.Type == ELightType::Directional)
            {
                BoundingBox.reset(0, 0, 0);
                setAutomaticCulling(ENodeCullingMode::Off);
            }
        }

        void SetRadius(float radius)
        {
            light.Radius = radius;
            light.Attenuation = vector3df(0.f, 1.f/radius, 0.f);
        }

        void onRegisterSceneNode()
        {
            //doLightRecalc();
            if(isVisible())
            {
                GetSceneManager().registerNodeForRendering(this, ESceneNodeRenderPass::Light);
            }
        }

        void render()
        {
            VideoDriver@ driver = GetVideoDriver();
            if (@driver == null)
                return;

            driver.addDynamicLight(light);
        }

        void serialize(FlaceSerializer@ serializer)
        {

        }

        void deserialize(FlaceDeserializer@ deserializer)
        {

        }

        private IrrAPI::Rendering::Light light;
    }
}