
namespace irrlicht::Nodes
{
    shared abstract class EmptySceneNode : SceneNode
    {

        EmptySceneNode(ISceneNode@ parent, const int id)
        {
            super(parent, id, vector3df(0,0,0), vector3df(0,0,0), vector3df(1,1,1));
            setAutomaticCulling(ENodeCullingMode::Off);
        }

        void OnRegisterSceneNode()
        {
        }
        
        void render()
        {
        }
    }
}