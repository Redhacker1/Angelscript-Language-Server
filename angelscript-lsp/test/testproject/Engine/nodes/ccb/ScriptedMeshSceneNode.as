using namespace IrrAPI::Rendering;
using namespace IrrAPI::SceneSystem;

namespace CopperCube::Nodes
{
    shared abstract class ScriptedMeshSceneNode : SceneNode
    {

        void onRegisterSceneNode()
        {
            int solid = 0;
            int transparent = 0;

            if(@model != null)
            {
            const int count = model.getMeshCount();

                VideoDriver@ driver = GetVideoDriver();
                for (int i = 0; i < count; ++i)
                {
                    const ScriptedMesh@ mesh = model.getMesh(i);

                    if(@driver != null)
                    {
                        ++solid;
                        continue;
                    }

                    auto@ renderer = driver.getMaterialRenderer(mesh.getMaterial().MaterialType);

                    if(@renderer != null)
                    {
                        if(renderer.isTransparent())
                        {
                            ++transparent;
                        }
                        else
                        {
                            ++solid;
                        }

                        if(transparent > 0 && solid > 0)
                        {
                            break;
                        }

                    }
                    else
                    {
                        ++solid;
                    }
                }
            }

            SceneManager@ manager = GetSceneManager();

            if(@manager == null)
                return;

            if(transparent > 0)
            {
                manager.registerNodeForRendering(@this, IrrAPI::SceneSystem::ESceneNodeRenderPass::Transparent);
            }

            if(solid > 0)
            {
                manager.registerNodeForRendering(@this, IrrAPI::SceneSystem::ESceneNodeRenderPass::Solid);
            }

        }

        void render()
        {
            
        }


        int passCount = 0;

        protected ScriptedModel@ model = ScriptedModel();

    }
}